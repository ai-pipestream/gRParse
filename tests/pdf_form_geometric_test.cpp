// The geometric fold of a PDF's AcroForm widgets, on hand-built pages: the
// Document a parse produced and the widgets, text cells and painted paths
// the backend sent, folded by fold_pdf_form_widgets_geometric. Each case
// states the whole body tree the fold leaves (support/document_outline.h,
// which also checks that the tree is sound). The keying's own choices are
// the library's (tests/form_keying); these cases pin what the fold writes.

#include <string>
#include <vector>

#include <google/protobuf/util/message_differencer.h>

#include "grparse/pdf_form_geometric.h"
#include "support/check.h"
#include "support/document_outline.h"
#include "support/form_page.h"

namespace {

using grparse_test::FormPage;
using grparse_test::outline;
using grparse_test::require;
using grparse_test::require_equal;
using grparse_test::TopLeft;
namespace docv1 = ai::pipestream::document::v1;
namespace pdfv1 = ai::protomolt::parse::pdf::v1;

const char* const kEngine = "grpc-pdfium";

std::vector<grparse::Warning> fold(FormPage* page, double time_limit_seconds = 10.0) {
  return grparse::fold_pdf_form_widgets_geometric({page->widgets}, kEngine, &page->document,
                                                  time_limit_seconds);
}

void require_box(const docv1::BoundingBox& box, const TopLeft& expected, const std::string& what) {
  require_equal(std::format("{} {} {} {}", box.l(), box.t(), box.r(), box.b()),
                std::format("{} {} {} {}", expected.l, expected.t, expected.r, expected.b), what);
  require(box.coord_origin() == docv1::COORD_ORIGIN_TOPLEFT, what + ": the origin is top-left");
}

void verify_printed_labels_become_keys() {
  FormPage page;
  page.text("Application", {72, 60, 200, 80}, docv1::DOC_ITEM_LABEL_SECTION_HEADER);
  page.text("Name", {72, 100, 110, 112});
  page.text("Date of birth", {72, 130, 150, 142});
  page.text("Sign and return this form.", {72, 200, 300, 212});
  page.field(pdfv1::FORM_FIELD_KIND_TEXT, "name", {160, 97, 400, 115}, "Ada")
      .set_alternate_name("Full name");
  page.field(pdfv1::FORM_FIELD_KIND_TEXT, "dob", {160, 127, 400, 145});

  const std::vector<grparse::Warning> warnings = fold(&page);

  require(warnings.empty(), "a page the keying read in full folds without a warning");
  require_equal(outline(page.document),
                "section_header \"Application\"\n"
                "field_region\n"
                "  field name=name kind=text value=\"Ada\"\n"
                "    field_key \"Name\"\n"
                "    field_value \"Ada\"\n"
                "  field name=dob kind=text\n"
                "    field_key \"Date of birth\"\n"
                "    field_value \"\"\n"
                "text \"Sign and return this form.\"\n",
                "the two labels become the keys of their fields, between the heading and the "
                "note, and leave the body");
  require_equal(page.document.texts_size(), 6,
                "the label paragraphs are gone: heading, note, two keys, two values");

  const docv1::FieldItem& name = page.document.field_items(0);
  require_equal(name.description(), "Full name", "the tooltip stays on the typed state");
  require_box(name.prov(0).bbox(), {72, 97, 400, 115}, "the field's box spans key and value");
  require_equal(name.prov(0).page_no(), 1, "the field's page");
  const docv1::TextItemBase& key = *grparse::text_base_of(page.document.texts(2));
  require_equal(key.text(), "Name", "the first new text is the key");
  require_box(key.prov(0).bbox(), {72, 100, 110, 112}, "the key sits where it is printed");
  require_equal(key.source(0).collector().collector(), "grparse", "the key's collector");
  require_equal(key.source(0).collector().model(), kEngine, "the key names the backend");
  const docv1::BaseTextItem& value = page.document.texts(3);
  require(value.has_field_value(), "a text widget shows a field value");
  require_equal(value.field_value().kind(), "fillable", "an editable widget's value kind");
  require_box(value.field_value().base().prov(0).bbox(), {160, 97, 400, 115},
              "the value sits at the widget");
  require_box(page.document.field_regions(0).prov(0).bbox(), {160, 97, 400, 145},
              "the region's box spans its values");
}

void verify_a_paragraph_around_its_widget_becomes_the_field() {
  FormPage page;
  page.text("The amount is               dollars, paid in full.", {72, 100, 400, 114});
  page.field(pdfv1::FORM_FIELD_KIND_TEXT, "amount", {150, 101, 210, 113}, "12");
  page.text("I agree to the terms.", {100, 150, 300, 162});
  page.field(pdfv1::FORM_FIELD_KIND_CHECK_BOX, "agree", {80, 150, 92, 162})
      .set_appearance_state("/Yes");

  require(fold(&page).empty(), "no warning");

  require_equal(outline(page.document),
                "field name=amount kind=text value=\"12\"\n"
                "  field_key \"The amount is               dollars, paid in full.\"\n"
                "  field_value \"12\"\n"
                "field_region\n"
                "  field name=agree kind=check_box\n"
                "    field_key \"I agree to the terms.\"\n"
                "    checkbox_selected \"Yes\"\n",
                "the paragraph that holds its widget is the field where it stood; the check "
                "box beside its sentence is a field of the body");
  require_equal(page.document.texts(0).text().base().text(),
                "The amount is               dollars, paid in full.",
                "the paragraph itself is the key: same item, relabelled");
  require_equal(page.document.texts(0).text().base().parent().ref(), "#/field_items/0",
                "and it hangs under the field");
}

void verify_a_list_item_keeps_its_place() {
  FormPage page;
  page.text("Terms", {72, 60, 200, 80}, docv1::DOC_ITEM_LABEL_SECTION_HEADER);
  const std::string list =
      grparse_test::add_group(&page.document, "#/body", docv1::GROUP_LABEL_LIST);
  page.text("Paid on            by cheque", {90, 100, 400, 114}, docv1::DOC_ITEM_LABEL_LIST_ITEM,
            true, list);
  page.text("Goods are returned within 30 days", {90, 120, 400, 134},
            docv1::DOC_ITEM_LABEL_LIST_ITEM, true, list);
  page.field(pdfv1::FORM_FIELD_KIND_TEXT, "paid", {140, 101, 200, 113});

  require(fold(&page).empty(), "no warning");

  require_equal(outline(page.document),
                "section_header \"Terms\"\n"
                "group\n"
                "  list_item \"\"\n"
                "    field name=paid kind=text\n"
                "      field_key \"Paid on            by cheque\"\n"
                "      field_value \"\"\n"
                "  list_item \"Goods are returned within 30 days\"\n",
                "the list keeps both items; the first one holds the field its text became");
  require(page.document.texts(1).has_list_item(), "the host is still a list item");
}

// A sentence with two blanks: one key, two values.
FormPage period(const std::string& first, const std::string& second) {
  FormPage page;
  page.text("From            to            inclusive", {72, 100, 400, 114});
  page.field(pdfv1::FORM_FIELD_KIND_TEXT, first, {100, 101, 150, 113}).set_flags(1);
  pdfv1::FormField& last = page.field(pdfv1::FORM_FIELD_KIND_TEXT, second, {170, 101, 220, 113});
  last.set_flags(1);
  last.set_alternate_name("Last day");
  return page;
}

void verify_a_key_over_several_widgets_carries_what_they_share() {
  FormPage different = period("from", "to");
  require(fold(&different).empty(), "no warning");
  require_equal(outline(different.document),
                "field kind=text\n"
                "  field_key \"From            to            inclusive\"\n"
                "  field_value \"\"\n"
                "  field_value \"\"\n",
                "one field with both values; widgets of two fields share no name");
  const docv1::FieldItem& mixed = different.document.field_items(0);
  require_equal(mixed.field_flags(), 1u, "the flags both widgets carry stay");
  require(mixed.read_only(), "and so does what they say");
  require(!mixed.has_description(), "a tooltip only one widget has is not the field's");
  require_equal(different.document.texts(1).field_value().kind(), "read_only",
                "each value still reads its own widget");

  FormPage same = period("period", "period");
  require(fold(&same).empty(), "no warning");
  require_equal(same.document.field_items(0).field_name(), "period",
                "widgets of one field keep its name");
}

// A ruled table of three rows and two columns between y 100 and 190.
int ruled_table(FormPage* page) {
  const int table = page->table({72, 100, 372, 190}, 3, 2);
  for (int row = 0; row < 3; ++row) {
    for (int column = 0; column < 2; ++column) {
      page->stroked_rectangle({72 + column * 150.0, 100 + row * 30.0, 222 + column * 150.0,
                               130 + row * 30.0});
    }
  }
  page->table_cell(table, "Item", 0, 0, {76, 108, 120, 120});
  page->table_cell(table, "Amount", 0, 1, {226, 108, 280, 120});
  page->table_cell(table, "Rent", 1, 0, {76, 138, 120, 150});
  page->table_cell(table, "", 1, 1, {226, 138, 368, 150});
  page->table_cell(table, "Total", 2, 0, {76, 168, 120, 180});
  return table;
}

void verify_table_cells_point_to_their_fields() {
  FormPage page;
  const int table = ruled_table(&page);
  page.field(pdfv1::FORM_FIELD_KIND_TEXT, "rent", {226, 134, 368, 156}, "950");
  page.field(pdfv1::FORM_FIELD_KIND_TEXT, "total", {300, 164, 368, 186});

  require(fold(&page).empty(), "no warning");

  require_equal(outline(page.document),
                "table (0,0)\"Item\" (0,1)\"Amount\" (1,0)\"Rent\" (1,1)->#/field_regions/0 "
                "(2,0)\"Total\" (2,1)->#/field_regions/1\n"
                "  field_region\n"
                "    field name=rent kind=text value=\"950\"\n"
                "      field_key \"Rent\"\n"
                "      field_value \"950\"\n"
                "      field_hint \"Amount\"\n"
                "  field_region\n"
                "    field name=total kind=text\n"
                "      field_key \"Total\"\n"
                "      field_value \"\"\n"
                "      field_hint \"Amount\"\n",
                "each cell with a widget points to a field region under the table; a "
                "field in a cell without text is keyed by the label of its row with the "
                "head of its column as hint, and both stay in their own cells");
  const docv1::TableData& data = page.document.tables(table).data();
  require_equal(data.grid(1).cells(1).ref().ref(), "#/field_regions/0",
                "the grid's copy of a cell points where the cell does");
  const docv1::TableCell& added = data.table_cells(5);
  require_equal(added.start_row_offset_idx(), 2, "the cell the structure lacked: its row");
  require_equal(added.end_col_offset_idx(), 2, "and its columns");
  require_box(added.bbox(), {300, 164, 368, 186}, "it takes the box of its values");
}

void verify_printed_cell_text_stays_ahead_of_the_field() {
  FormPage page;
  const int table = ruled_table(&page);
  page.table_cell(table, "2024", 2, 1, {226, 168, 260, 180});
  page.field(pdfv1::FORM_FIELD_KIND_TEXT, "total", {300, 164, 368, 186});

  require(fold(&page).empty(), "no warning");

  require_equal(outline(page.document),
                "table (0,0)\"Item\" (0,1)\"Amount\" (1,0)\"Rent\" (1,1)\"\" (2,0)\"Total\" "
                "(2,1)->#/field_regions/0\n"
                "  field_region\n"
                "    text \"2024\"\n"
                "    field name=total kind=text\n"
                "      field_key \"Total\"\n"
                "      field_value \"\"\n"
                "      field_hint \"Amount\"\n",
                "text printed in the cell beside the widget is kept, ahead of the field");
  require_box(page.document.texts(0).text().base().prov(0).bbox(), {226, 168, 260, 180},
              "the kept text sits where the cell had it");
}

void verify_a_painted_value_is_not_repeated() {
  FormPage page;
  page.text("Name", {72, 100, 110, 112});
  page.text("Ada Lovelace", {124, 100, 200, 112});
  page.field(pdfv1::FORM_FIELD_KIND_TEXT, "name", {120, 97, 400, 115}, "Ada Lovelace");

  require(fold(&page).empty(), "no warning");

  require_equal(outline(page.document),
                "field_region\n"
                "  field name=name kind=text value=\"Ada Lovelace\"\n"
                "    field_key \"Name\"\n"
                "    field_value \"Ada Lovelace\"\n",
                "the block that only shows the filled value again leaves the body");
  require_equal(page.document.texts_size(), 2, "the key and the value are all the text left");
}

void verify_a_push_button_keeps_a_bare_field() {
  FormPage page;
  page.text("Name", {72, 100, 110, 112});
  page.field(pdfv1::FORM_FIELD_KIND_TEXT, "name", {120, 97, 400, 115});
  pdfv1::FormField& button =
      page.field(pdfv1::FORM_FIELD_KIND_PUSH_BUTTON, "submit", {120, 160, 200, 180});
  button.set_flags(1u << 16);

  require(fold(&page).empty(), "no warning");

  require_equal(outline(page.document),
                "field_region\n"
                "  field name=name kind=text\n"
                "    field_key \"Name\"\n"
                "    field_value \"\"\n"
                "  field name=submit kind=push_button\n",
                "a widget the keying leaves out keeps its state on a field of its own");
  require_box(page.document.field_items(1).prov(0).bbox(), {120, 160, 200, 180},
              "the bare field sits at its widget");
}

void verify_a_form_area_is_keyed_line_by_line() {
  FormPage page;
  // The page layout marked a form and no finer block in it: its labels
  // arrive as one item.
  page.block({{"Name", {72, 100, 92, 112}},
              {"Phone", {72, 130, 97, 142}},
              {"Office", {72, 300, 102, 312}},
              {"use", {106, 300, 121, 312}},
              {"only", {125, 300, 145, 312}}},
             docv1::DOC_ITEM_LABEL_FORM);
  page.field(pdfv1::FORM_FIELD_KIND_TEXT, "name", {120, 97, 400, 115});
  page.field(pdfv1::FORM_FIELD_KIND_TEXT, "phone", {120, 127, 400, 145});

  require(fold(&page).empty(), "no warning");

  require_equal(outline(page.document),
                "field_region\n"
                "  field name=name kind=text\n"
                "    field_key \"Name\"\n"
                "    field_value \"\"\n"
                "  field name=phone kind=text\n"
                "    field_key \"Phone\"\n"
                "    field_value \"\"\n"
                "text \"Office use only\"\n",
                "each printed line of the area is a label of its own: two become keys, the "
                "third stays a paragraph");
}

void verify_a_page_without_text_cells_is_keyed_from_its_blocks() {
  FormPage page;
  // The document has the label (recognized from a raster); the backend sent
  // no text cells for the page.
  page.text("Email", {72, 100, 110, 112}, docv1::DOC_ITEM_LABEL_TEXT, false);
  page.field(pdfv1::FORM_FIELD_KIND_TEXT, "email", {120, 97, 400, 115});
  page.widgets.text_cells_read = false;
  page.widgets.content_gap = "the backend does not read text cells";

  const std::vector<grparse::Warning> warnings = fold(&page);

  require_equal(warnings.size(), size_t{1}, "the gap is reported once");
  require(warnings[0].code == docv1::WARNING_CODE_PAGE_PASS_INCOMPLETE,
          "as an incomplete page pass");
  require_equal(warnings[0].page_no.value_or(0), 1, "on its page");
  require_equal(warnings[0].message,
                "form field keying, page 1: the page's words were not read (the backend does "
                "not read text cells); printed lines were formed from the document's own word "
                "boxes",
                "the warning says what was missing and what the keying did instead");
  require_equal(outline(page.document),
                "field_region\n"
                "  field name=email kind=text\n"
                "    field_key \"Email\"\n"
                "    field_value \"\"\n",
                "the block still names the widget beside it");
}

void verify_missing_rules_are_reported_for_a_page_with_tables() {
  FormPage page;
  ruled_table(&page);
  page.field(pdfv1::FORM_FIELD_KIND_TEXT, "rent", {226, 134, 368, 156});
  page.widgets.shapes.clear();
  page.widgets.shapes_read = false;
  page.widgets.content_gap = "the backend does not read painted paths";

  const std::vector<grparse::Warning> warnings = fold(&page);

  require_equal(warnings.size(), size_t{1}, "the gap is reported once");
  require_equal(warnings[0].message,
                "form field keying, page 1: the page's printed rules were not read (the "
                "backend does not read painted paths); values in its tables were placed by "
                "the detected table cells alone, and no label was matched to its field by "
                "the cell printed around them",
                "the warning says what was missing and what the keying did instead");
  require_equal(page.document.tables(0).data().table_cells(3).ref().ref(), "#/field_regions/0",
                "the detected cell still takes its field");
}

void verify_an_abstaining_page_keeps_its_values() {
  FormPage page;
  page.text("Item 0", {40, 60, 78, 70});
  page.field(pdfv1::FORM_FIELD_KIND_TEXT, "f0", {82, 58, 124, 72}, "one");
  page.text("Item 1", {130, 60, 168, 70});
  page.field(pdfv1::FORM_FIELD_KIND_TEXT, "f1", {172, 58, 214, 72});

  // No time at all for the page's integer program.
  const std::vector<grparse::Warning> warnings = fold(&page, 0.0);

  require_equal(warnings.size(), size_t{1}, "the abstention is reported once");
  require(warnings[0].message.starts_with(
              "form field keying, page 1: the keying abstained (Time limit reached."),
          "the warning names the page and the solver's reason, got: " + warnings[0].message);
  require(warnings[0].message.ends_with("values outside tables are kept without keys"),
          "and what became of the values, got: " + warnings[0].message);
  require_equal(outline(page.document),
                "text \"Item 0\"\n"
                "field_region\n"
                "  field name=f0 kind=text value=\"one\"\n"
                "    field_value \"one\"\n"
                "text \"Item 1\"\n"
                "field_region\n"
                "  field name=f1 kind=text\n"
                "    field_value \"\"\n",
                "every value is kept, without a key, and the printed text stays in the body");
}

// A page full of words with a field after each, 100 to a line.
FormPage crowded(int fields, int words) {
  FormPage page;
  const auto at = [](int index, double right) {
    const double x = 10.0 + (index % 100) * 20.0 + right;
    const double y = 10.0 + (index / 100) * 12.0;
    return TopLeft{x, y, x + 8.0, y + 10.0};
  };
  for (int i = 0; i < words; ++i) page.text("word" + std::to_string(i), at(i, 0.0));
  for (int i = 0; i < fields; ++i) {
    page.field(pdfv1::FORM_FIELD_KIND_TEXT, "f" + std::to_string(i), at(i, 10.0),
               "v" + std::to_string(i));
  }
  return page;
}

// Every field of the page as it came, in order, none with a key.
void require_unkeyed(const FormPage& page, int texts) {
  require_equal(static_cast<size_t>(page.document.field_items_size()), page.widgets.fields.size(),
                "a field item per widget");
  for (int i = 0; i < page.document.field_items_size(); ++i) {
    const docv1::FieldItem& field = page.document.field_items(i);
    const std::string name = std::to_string(i);
    require_equal(field.field_name(), "f" + name, "field " + name + " keeps its name");
    require_equal(field.value(), "v" + name, "field " + name + " keeps its value");
  }
  int printed = 0;
  for (const docv1::BaseTextItem& text : page.document.texts()) {
    require(grparse::text_base_of(text) == nullptr ||
                grparse::text_base_of(text)->label() != docv1::DOC_ITEM_LABEL_FIELD_KEY,
            "no field has a key");
    if (!text.has_field_value()) ++printed;
  }
  require_equal(printed, texts, "the printed text stays");
}

// 300 fields side by side under 300 words are within the limits on the
// page's size, and made half a million candidates over minutes before the
// limit on their number was asked.
void verify_the_search_for_candidates_is_bounded() {
  FormPage page = crowded(300, 300);
  const std::vector<grparse::Warning> warnings = fold(&page);
  require_equal(warnings.size(), size_t{1}, "the abstention is reported once");
  require_equal(warnings[0].message,
                "form field keying, page 1: the keying abstained (skipped: 300 values x 300 key "
                "texts exceed the search limit); values outside tables are kept without keys",
                "the search gives up and says so");
  require_unkeyed(page, 300);
}

void verify_a_rastered_page_is_keyed_in_its_own_units() {
  // 144 DPI: two document units per point.
  FormPage page(2.0);
  page.text("Name", {72, 100, 110, 112});
  page.field(pdfv1::FORM_FIELD_KIND_TEXT, "name", {160, 97, 400, 115});

  require(fold(&page).empty(), "no warning");

  const docv1::TextItemBase& key = *grparse::text_base_of(page.document.texts(0));
  require_equal(key.text(), "Name", "the label is the key");
  require_box(key.prov(0).bbox(), {144, 200, 220, 224}, "the key's box in raster units");
  require_box(page.document.field_items(0).prov(0).bbox(), {144, 194, 800, 230},
              "the field's box in raster units");
}

void verify_each_page_is_keyed_by_its_own_text() {
  FormPage first;
  first.text("Name", {72, 100, 110, 112});
  first.field(pdfv1::FORM_FIELD_KIND_TEXT, "name", {160, 97, 400, 115});
  // The second page prints the same label in the same place.
  FormPage second(1.0, 2);
  second.text("Name", {72, 100, 110, 112});
  second.field(pdfv1::FORM_FIELD_KIND_TEXT, "spouse", {160, 97, 400, 115});
  grparse_test::add_page(&first.document, 2, FormPage::kWidth, FormPage::kHeight);
  const std::string label =
      grparse_test::add_text(&first.document, "#/body", docv1::BaseTextItem::kText,
                             docv1::DOC_ITEM_LABEL_TEXT, "Name");
  first.place(grparse_test::add_prov(first.base(label)->mutable_prov(), 2, 0, 0, 0, 0)
                  ->mutable_bbox(),
              {72, 100, 110, 112});

  const std::vector<grparse::Warning> warnings = grparse::fold_pdf_form_widgets_geometric(
      {first.widgets, second.widgets}, kEngine, &first.document);

  require(warnings.empty(), "no warning");
  require_equal(outline(first.document),
                "field_region\n"
                "  field name=name kind=text\n"
                "    field_key \"Name\"\n"
                "    field_value \"\"\n"
                "field_region\n"
                "  field name=spouse kind=text\n"
                "    field_key \"Name\"\n"
                "    field_value \"\"\n",
                "one region per page, each field keyed by its own page's label");
  require_equal(first.document.field_items(1).prov(0).page_no(), 2, "the second field's page");
  require_equal(first.document.texts_size(), 4, "both label paragraphs left the body");
}

void verify_the_fold_is_deterministic() {
  const auto build = [] {
    FormPage page;
    ruled_table(&page);
    page.text("Tenant", {72, 60, 110, 72});
    page.text("Notes", {72, 220, 110, 232});
    page.field(pdfv1::FORM_FIELD_KIND_TEXT, "tenant", {120, 57, 400, 75});
    page.field(pdfv1::FORM_FIELD_KIND_TEXT, "rent", {226, 134, 368, 156});
    page.field(pdfv1::FORM_FIELD_KIND_TEXT, "notes", {120, 217, 400, 235});
    return page;
  };
  FormPage once = build();
  FormPage again = build();
  fold(&once);
  fold(&again);
  require(google::protobuf::util::MessageDifferencer::Equals(once.document, again.document),
          "the same page folds to the same document");
  require_equal(outline(once.document),
                "field_region\n"
                "  field name=tenant kind=text\n"
                "    field_key \"Tenant\"\n"
                "    field_value \"\"\n"
                "table (0,0)\"Item\" (0,1)\"Amount\" (1,0)\"Rent\" (1,1)->#/field_regions/0 "
                "(2,0)\"Total\"\n"
                "  field_region\n"
                "    field name=rent kind=text\n"
                "      field_key \"Rent\"\n"
                "      field_value \"\"\n"
                "      field_hint \"Amount\"\n"
                "field_region\n"
                "  field name=notes kind=text\n"
                "    field_key \"Notes\"\n"
                "    field_value \"\"\n",
                "fields above and below a table read in their place around it");
}

}  // namespace

int main() {
  return grparse_test::run_test_main(
      "pdf-form-geometric-test", "keys, places, tables, warnings and page spaces hold",
      {verify_printed_labels_become_keys,
       verify_a_paragraph_around_its_widget_becomes_the_field,
       verify_a_list_item_keeps_its_place,
       verify_a_key_over_several_widgets_carries_what_they_share,
       verify_table_cells_point_to_their_fields,
       verify_printed_cell_text_stays_ahead_of_the_field,
       verify_a_painted_value_is_not_repeated,
       verify_a_push_button_keeps_a_bare_field,
       verify_a_form_area_is_keyed_line_by_line,
       verify_a_page_without_text_cells_is_keyed_from_its_blocks,
       verify_missing_rules_are_reported_for_a_page_with_tables,
       verify_an_abstaining_page_keeps_its_values,
       verify_the_search_for_candidates_is_bounded,
       verify_a_rastered_page_is_keyed_in_its_own_units,
       verify_each_page_is_keyed_by_its_own_text,
       verify_the_fold_is_deterministic});
}
